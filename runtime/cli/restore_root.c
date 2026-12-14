// `vmia restore FILE` without --root: the root its snapshot needs, found by the command line on
// every host (restore_root.h; refactor/11-snapshot.md, "根从哪里来").

#include "restore_root.h"
#include "environment.h"

#include "core/host_preflight.h"
#include "core/instance/launch.h"
#include "core/fetch/fetch.h"
#include "core/snapshot/preflight.h"
#include "core/util/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The most a fetched pack may be, and what is read of it at a time.
enum { PACK_BYTES_MAX = 1u << 30, PACK_PART = 4u << 20 };

// A file at a URL, read with range requests (core/fetch/fetch.h) as a SnapshotSource: the one way
// core reads plain HTTP as well as HTTPS, and how a restore reads a snapshot at a URL.
typedef struct {
    FetchRangeSession *session;
    int allow_http;
    char error[256];
} RemoteFile;

static int remote_read(void *context, uint64_t offset, size_t length, void *out) {
    RemoteFile *file = context;
    FetchRangeRequest request = {.offset = offset, .length = length, .allow_http = file->allow_http};
    FetchRangeResult result = {0};
    return fetch_range_session_read(file->session, &request, out, &result, file->error, sizeof(file->error)) ? -1 : 0;
}

// 0 with `source` reading `url`, or -1 with why in file->error. remote_close ends it either way.
static int remote_open(RemoteFile *file, SnapshotSource *source, const char *url) {
    FetchSettings settings;
    environment_fetch_settings(&settings, 0);
    *file = (RemoteFile){.allow_http = !strncmp(url, "http://", 7)};
    file->session = fetch_range_session_new(&settings, url, file->allow_http, file->error, sizeof(file->error));
    if (!file->session) return -1;
    unsigned char probe;
    FetchRangeRequest request = {.offset = 0, .length = 1, .allow_http = file->allow_http};
    FetchRangeResult result = {0};
    if (fetch_range_session_read(file->session, &request, &probe, &result, file->error, sizeof(file->error)))
        return -1;
    if (!result.total_size) {
        snprintf(file->error, sizeof(file->error), "the server does not say the file's size (Content-Range)");
        return -1;
    }
    *source = (SnapshotSource){.size = result.total_size, .read = remote_read, .context = file};
    return 0;
}

static void remote_close(RemoteFile *file) {
    fetch_range_session_free(file->session);
    file->session = NULL;
}

typedef struct {
    char sha256[65];
    int read_only;
    char url[sizeof(((SnapshotInventory *)0)->root_source)];
} WantedRoot;

static int wanted_root(const SnapshotSource *source, void *out) {
    WantedRoot *wanted = out;
    SnapshotInventory *inventory = snapshot_inventory(source);
    if (!inventory) return -1;
    int found = snapshot_root_pack(inventory, wanted->sha256, &wanted->read_only);
    if (found) memcpy(wanted->url, inventory->root_source, sizeof(wanted->url));
    snapshot_inventory_free(inventory);
    return found ? 0 : -1;
}

static int pack_digest(const SnapshotSource *source, void *out) { return snapshot_pack_digest(source, out); }

// The pack's bytes as they come: written to the file and hashed.
typedef struct {
    InstanceFile *file;
    Sha256 hash;
    uint64_t bytes;
} PackSink;

static int pack_write(void *context, const void *data, size_t size) {
    PackSink *sink = context;
    sha256_update(&sink->hash, data, size);
    sink->bytes += size;
    return instance_file_write(sink->file, data, size);
}

// http://: what the server has, read with range requests (RemoteFile), which is the one way core
// fetches plain HTTP; what is kept is checked by its digest, not by where it came
// from. https:// is one GET (core/fetch/fetch.h), redirections followed.
static int fetch_into(const char *url, PackSink *sink, char *why, size_t capacity) {
    FetchSettings settings;
    environment_fetch_settings(&settings, PACK_BYTES_MAX);
    if (strncmp(url, "http://", 7)) {
        ByteSink bytes = {pack_write, sink};
        return fetch_url(&settings, url, &bytes, why, capacity) ? -1 : 0;
    }
    SnapshotSource source;
    RemoteFile remote;
    if (remote_open(&remote, &source, url)) {
        snprintf(why, capacity, "%s", remote.error[0] ? remote.error : "cannot reach it");
        remote_close(&remote);
        return -1;
    }
    unsigned char *part = source.size <= PACK_BYTES_MAX ? malloc(PACK_PART) : NULL;
    int failed = !part;
    if (failed) snprintf(why, capacity, "%s", source.size > PACK_BYTES_MAX ? "it is larger than vmia takes" : "out of memory");
    for (uint64_t at = 0; !failed && at < source.size;) {
        size_t length = source.size - at < PACK_PART ? (size_t)(source.size - at) : PACK_PART;
        if (source.read(source.context, at, length, part)) {
            snprintf(why, capacity, "%s", remote.error[0] ? remote.error : "the transfer failed");
            failed = 1;
        } else if (pack_write(sink, part, length)) {
            snprintf(why, capacity, "cannot write the pack");
            failed = 1;
        }
        at += length;
    }
    free(part);
    remote_close(&remote);
    return failed ? -1 : 0;
}

// Fetches `url` into `path`, which appears whole or not at all, and only with the SHA-256
// `sha256`. 0, or -1 with why in `why`.
static int fetch_pack(const char *url, const char *path, const char *sha256, char *why, size_t capacity) {
    fprintf(stderr, "vmia: fetching the snapshot's root file system from %s\n", url);
    PackSink sink = {instance_file_begin(path), {0}, 0};
    if (!sink.file) {
        snprintf(why, capacity, "cannot write %s", path);
        return -1;
    }
    sha256_init(&sink.hash);
    if (fetch_into(url, &sink, why, capacity)) {
        instance_file_abort(sink.file);
        return -1;
    }
    unsigned char digest[SHA256_DIGEST_BYTES];
    char text[65];
    sha256_final(&sink.hash, digest);
    for (int i = 0; i < SHA256_DIGEST_BYTES; ++i) snprintf(text + 2 * i, 3, "%02x", digest[i]);
    if (strcmp(text, sha256)) {
        snprintf(why, capacity, "what it serves has SHA-256 %s", text);
        instance_file_abort(sink.file);
        return -1;
    }
    if (instance_file_commit(sink.file)) {
        snprintf(why, capacity, "cannot write %s", path);
        return -1;
    }
    fprintf(stderr, "vmia: kept as %s (%.1f MiB, SHA-256 checked)\n", path, (double)sink.bytes / 1048576.0);
    return 0;
}

int restore_find_root(const char *state_dir, RunSpec *spec) {
    static char pack[ENVIRONMENT_PATH_MAX], url[sizeof(((WantedRoot *)0)->url)];
    WantedRoot wanted = {0};
    // Not a snapshot this can read, or one whose root is not a pack: the restore says what it needs.
    // A snapshot at a URL is read where it is, with range requests, as the restore reads it.
    if (!strncmp(spec->restore, "http://", 7) || !strncmp(spec->restore, "https://", 8)) {
        SnapshotSource source;
        RemoteFile remote;
        if (remote_open(&remote, &source, spec->restore)) {
            fprintf(stderr, "vmia: cannot open %s: %s\n", spec->restore, remote.error[0] ? remote.error : "cannot reach it");
            remote_close(&remote);
            return INSTANCE_FAILED;
        }
        int found = wanted_root(&source, &wanted);
        remote_close(&remote);
        if (found) return 0;
    } else if (preflight_read_file(spec->restore, wanted_root, &wanted)) return 0;
    char directory[ENVIRONMENT_PATH_MAX];
    if (snprintf(directory, sizeof(directory), "%s/packs", state_dir) >= (int)sizeof(directory) ||
        snprintf(pack, sizeof(pack), "%s/%s.pack", directory, wanted.sha256) >= (int)sizeof(pack)) {
        fprintf(stderr, "vmia: the state directory's path is too long: %s\n", state_dir);
        return INSTANCE_FAILED;
    }
    // A pack kept here was checked when it was kept; one that was changed since is not taken.
    char digest[65];
    int kept = instance_path_kind(pack) == INSTANCE_PATH_FILE;
    if (kept && (preflight_read_file(pack, pack_digest, digest) || strcmp(digest, wanted.sha256))) {
        fprintf(stderr, "vmia: %s is not the pack its name says: fetching it again\n", pack);
        (void)remove(pack);
        kept = 0;
    }
    if (!kept) {
        char why[512];
        if (!wanted.url[0])
            snprintf(why, sizeof(why), "the snapshot does not say where it can be fetched");
        else if (instance_make_directory(directory))
            snprintf(why, sizeof(why), "cannot make %s", directory);
        else if (!fetch_pack(wanted.url, pack, wanted.sha256, why, sizeof(why)))
            kept = 1;
        if (!kept) {
            fprintf(stderr,
                    "vmia: the snapshot's root is the rootfs pack with SHA-256 %s%s%s, and it is not in %s: %s\n"
                    "vmia: give the pack with --root PACK (or its directory's files with --root DIR --remap /)\n",
                    wanted.sha256, wanted.url[0] ? ", published at " : "", wanted.url, directory, why);
            return INSTANCE_FAILED;
        }
    }
    memcpy(url, wanted.url, sizeof(url));
    spec->root_kind = RUN_ROOT_PACK;
    spec->root = (RunMount){.host = pack, .guest = "/", .read_only = wanted.read_only != 0};
    // A snapshot of what is restored says again where its root comes from.
    if (!spec->root_source && url[0]) spec->root_source = url;
    return 0;
}
